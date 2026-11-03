// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include "demux/demux_internal.hpp"
#include "timing/clock_map.hpp"
#include "timing/timestamp_domain.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
using namespace aribcaption;

namespace kirino::caption {
bool milliseconds(KirinoTime time, int64_t &out) noexcept {
  int64_t us = 0;
  if (!time.valid || time.timescale <= 0 ||
      !kirino::time::rescale_to_microseconds(time.value, {1, uint32_t(time.timescale)}, us))
    return false;
  out = us / 1000;
  return out != PTS_NOPTS;
}

size_t charge(const Caption &c, int32_t max_width, int32_t max_height) noexcept {
  size_t total = sizeof(Caption) + sizeof(Document) + 128 + c.text.capacity();
  auto add = [&](size_t n) {
    if (n > SIZE_MAX - total)
      total = SIZE_MAX;
    else
      total += n;
  };
  add(c.regions.capacity() * sizeof(CaptionRegion));
  size_t chars = 0;
  for (const auto &r : c.regions) {
    if (r.width < 0 || r.width > 2 * max_width || r.height < 0 || r.height > 2 * max_height ||
        r.x < -2 * max_width || r.x > 2 * max_width || r.y < -2 * max_height ||
        r.y > 2 * max_height)
      return SIZE_MAX;
    add(r.chars.capacity() * sizeof(CaptionChar));
    chars += r.chars.size();
    for (const auto &ch : r.chars) {
      if (ch.char_width < 0 || ch.char_width > max_width || ch.char_height < 0 ||
          ch.char_height > max_height || ch.char_horizontal_spacing < 0 ||
          ch.char_horizontal_spacing > max_width || ch.char_vertical_spacing < 0 ||
          ch.char_vertical_spacing > max_height || !std::isfinite(ch.char_horizontal_scale) ||
          ch.char_horizontal_scale <= 0 || ch.char_horizontal_scale > 4 ||
          !std::isfinite(ch.char_vertical_scale) || ch.char_vertical_scale <= 0 ||
          ch.char_vertical_scale > 4)
        return SIZE_MAX;
    }
  }
  if (chars > 4096 || c.drcs_map.size() > 256 || c.plane_width <= 0 || c.plane_height <= 0 ||
      c.plane_width > max_width || c.plane_height > max_height)
    return SIZE_MAX;
  for (const auto &[key, d] : c.drcs_map) {
    (void)key;
    add(sizeof(DRCS) + 128);
    add(d.pixels.capacity());
    add(d.md5.capacity());
    add(d.alternative_text.capacity());
  }
  return total;
}
} // namespace kirino::caption

namespace {
size_t context_cost(const kirino_b24::State &state) {
  size_t decoders = 0;
  for (unsigned i = 0; i < state.catalog.language_count; ++i)
    decoders += state.catalog.languages[i].supported != 0;
  // Decoder DRCS copies include maps, digests and the retained packed pixels.
  auto copies = 1 + 2 * std::max<size_t>(decoders, 1);
  auto bytes = kirino_b24::context_bytes(state);
  return bytes > SIZE_MAX / copies ? SIZE_MAX : bytes * copies;
}
} // namespace

KirinoCaption::KirinoCaption(KirinoCaptionConfig requested) : config(requested) {
  if (!config.max_input_bytes)
    config.max_input_bytes = 1024 * 1024;
  if (!config.max_retained_bytes)
    config.max_retained_bytes = 8 * 1024 * 1024;
  if (!config.max_captions)
    config.max_captions = 64;
  if (!config.max_image_bytes)
    config.max_image_bytes = 64 * 1024 * 1024;
  if (!config.max_regions)
    config.max_regions = 64;
  if (config.plane == KIRINO_CAPTION_PLANE_UNKNOWN)
    config.plane = KIRINO_CAPTION_PLANE_CAPTION;
  if (config.budget) {
    budget = kirino::caption::share_budget(config.budget);
  } else {
    auto images = config.max_image_bytes > SIZE_MAX / 2 ? SIZE_MAX : config.max_image_bytes * 2;
    KirinoCaptionBudgetConfig limits{config.max_retained_bytes, 32, images, 32};
    KirinoCaptionBudget *raw = nullptr;
    auto status = kirino_caption_budget_create(&limits, &raw);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
    budget = {raw, kirino_caption_budget_release};
  }
}

KirinoStatus KirinoCaption::initialize() {
  context.SetLogcatCallback([](LogLevel, const char *) {});
  if (config.format == KIRINO_CAPTION_FORMAT_B62) {
    b62 = std::make_unique<B62Decoder>(context, caption_type());
    return KIRINO_OK;
  }
  decoders[0] = stage(state, 0);
  return decoders[0] ? KIRINO_OK : KIRINO_UNSUPPORTED;
}

std::unique_ptr<Decoder> KirinoCaption::stage(const kirino_b24::State &s, uint8_t tag) {
  const kirino_b24::Language *language = nullptr;
  for (unsigned i = 0; i < s.catalog.language_count; ++i)
    if (s.catalog.languages[i].language_tag == tag)
      language = &s.catalog.languages[i];
  if (language && !language->supported)
    return {};
  auto d = std::make_unique<Decoder>(context);
  if (!d->Initialize(language && language->tcs == 1 ? EncodingScheme::kARIB_STD_B24_UTF8
                                                    : EncodingScheme::kARIB_STD_B24_JIS,
                     caption_type(),
                     config.profile == KIRINO_CAPTION_PROFILE_C ? Profile::kProfileC
                                                                : Profile::kProfileA))
    return {};
  DecodeResult ignored;
  if (language) {
    std::vector<uint8_t> body{0, 1, language->dmf};
    if (language->dc_valid)
      body.push_back(language->dc);
    body.insert(body.end(), std::begin(language->iso6392), std::end(language->iso6392));
    body.push_back(uint8_t(language->format << 4 | language->tcs << 2 | language->rollup));
    kirino_b24::Languages unused{};
    size_t loop = 0;
    kirino_b24::ParsedUnits parsed;
    if (!kirino_b24::parse({s.catalog.management_group, s.catalog.management_version, s.management},
                           unused, loop, parsed))
      return {};
    const auto &settings = parsed.bytes;
    body.insert(body.end(), {uint8_t(settings.size() >> 16), uint8_t(settings.size() >> 8),
                             uint8_t(settings.size())});
    body.insert(body.end(), settings.begin(), settings.end());
    auto management = kirino_b24::packet(kind(), 0, body);
    if (d->Decode(management.data(), management.size(), PTS_NOPTS, ignored) == DecodeStatus::kError)
      return {};
  }
  for (const auto &[key, definition] : kirino_b24::merged_definitions(s, tag)) {
    (void)key;
    const auto &u = definition->unit;
    std::vector<uint8_t> statement{0, uint8_t(u.size() >> 16), uint8_t(u.size() >> 8),
                                   uint8_t(u.size())};
    statement.insert(statement.end(), u.begin(), u.end());
    auto packet = kirino_b24::packet(kind(), 1, statement);
    if (d->Decode(packet.data(), packet.size(), PTS_NOPTS, ignored) == DecodeStatus::kError)
      return {};
  }
  return d;
}

KirinoStatus KirinoCaption::feed(const KirinoPacket &packet, const KirinoCaptionFeedClock *clock) {
  const auto &p = packet.view;
  if (b62) {
    if (clock && (clock->observation.source.value != config.observation.source.value ||
                  clock->observation.acquisition_epoch != config.observation.acquisition_epoch))
      return KIRINO_CANCELLED;
    return feed_b62(packet);
  }
  if (clock && (clock->observation.source.value != config.observation.source.value ||
                clock->observation.acquisition_epoch != config.observation.acquisition_epoch))
    return KIRINO_CANCELLED;
  if (p.epoch != config.epoch || (p.pts.valid && p.pts.epoch != config.epoch))
    return KIRINO_CANCELLED;
  if (p.codec != KIRINO_CODEC_ARIB_CAPTION)
    return KIRINO_UNSUPPORTED;
  if (p.payload_size > config.max_input_bytes)
    return KIRINO_LIMIT;
  if (p.corrupt || !p.payload || !p.payload_size) {
    state.assembly.discard();
    return KIRINO_INVALID_DATA;
  }
  if (clock) {
    auto status = update_clock(clock);
    if (status != KIRINO_OK)
      return status;
  }
  KirinoTime admitted = p.pts;
  if (kind() && !admitted.valid && clock)
    admitted = clock->detection_time;
  int64_t pts = 0;
  if (admitted.valid && admitted.epoch != config.epoch)
    return KIRINO_CANCELLED;
  if (!state.assembly.active) {
    assembly_pts = admitted;
    assembly_offset = p.physical_offset;
  }
  kirino_b24::Group group;
  auto result = state.assembly.admit(p.payload, p.payload_size, kind(),
                                     std::min<size_t>(config.max_input_bytes, 65535), group);
  if (state.assembly.discarded) {
    assembly_pts = admitted;
    assembly_offset = p.physical_offset;
  }
  auto assembly_bytes = context_cost(state);
  if (!kirino_b24::within_context_budget(state) || assembly_bytes > config.max_retained_bytes ||
      retained > config.max_retained_bytes - assembly_bytes) {
    state.assembly.discard();
    return KIRINO_LIMIT;
  }
  if (result == kirino_b24::KIRINO_ARIB_CAPTION_PENDING) {
    context_reservation = std::make_unique<kirino::caption::Charge>(budget, assembly_bytes);
    return KIRINO_OK;
  }
  if (result != kirino_b24::KIRINO_ARIB_CAPTION_OK)
    return result == kirino_b24::KIRINO_ARIB_CAPTION_CAPACITY_EXCEEDED ? KIRINO_LIMIT
                                                                       : KIRINO_INVALID_DATA;
  kirino_b24::Languages observed{};
  size_t loop = 0;
  kirino_b24::ParsedUnits parsed;
  if (!kirino_b24::parse(group, observed, loop, parsed))
    return KIRINO_INVALID_DATA;
  bool management = (group.id & 15) == 0;
  if (management) {
    for (unsigned i = 0; i < observed.language_count; ++i) {
      auto &language = observed.languages[i];
      language.supported =
          kirino_b24::language_supported(language, observed.management_tmd, config.profile);
      if (config.profile == KIRINO_CAPTION_PROFILE_C)
        language.supported &=
            (group.id == 0 && observed.language_count == 1 && language.language_tag == 0) ||
            (group.id == 0x20 && observed.language_count == 2);
    }
  }
  kirino_b24::TimeControl control;
  if (!kirino_b24::time_control(group, control)) {
    if (management || kind() || !kirino::caption::milliseconds(assembly_pts, pts))
      return KIRINO_INVALID_DATA;
    control = {};
  }
  if (!management && !kind() && !kirino::caption::milliseconds(assembly_pts, pts))
    return KIRINO_INVALID_DATA;
  if (!management && kind() && config.has_caption_timing &&
      ((config.caption_timing == 0 && control.mode != 0) ||
       (config.caption_timing == 2 && control.mode == 0) || config.caption_timing == 1))
    return KIRINO_UNSUPPORTED;
  unsigned tag = management ? 8 : (group.id & 15) - 1;
  if (!management && state.catalog.observed && (group.id & 0x20) != state.catalog.management_group)
    return KIRINO_OK;
  std::vector<uint8_t> body(group.body.begin(), group.body.begin() + loop - 3);
  body.insert(body.end(), {uint8_t(parsed.bytes.size() >> 16), uint8_t(parsed.bytes.size() >> 8),
                           uint8_t(parsed.bytes.size())});
  body.insert(body.end(), parsed.bytes.begin(), parsed.bytes.end());
  auto staged = state;
  if (!management && config.profile == KIRINO_CAPTION_PROFILE_C)
    staged.definitions[tag].clear();
  if (management) {
    if (state.catalog.observed && state.catalog.management_group == group.id &&
        state.catalog.management_version == group.version)
      return state.management == body ? KIRINO_OK : KIRINO_INVALID_DATA;
    staged.definitions = {};
    staged.next_order = 1;
    staged.management = body;
    for (unsigned i = 0; i < observed.language_count; ++i)
      if (observed.languages[i].supported) {
        observed.selected_tag = observed.languages[i].language_tag;
        observed.selected_tag_valid = 1;
        break;
      }
    if (state.catalog.catalog_revision == UINT64_MAX)
      return KIRINO_LIMIT;
    observed.catalog_revision = state.catalog.catalog_revision + 1;
    staged.catalog = observed;
  }
  if (!kirino_b24::retain_definitions(staged, tag, parsed.definitions))
    return KIRINO_LIMIT;
  auto bytes = context_cost(staged);
  if (!kirino_b24::within_context_budget(staged) || bytes > config.max_retained_bytes ||
      retained > config.max_retained_bytes - bytes)
    return KIRINO_LIMIT;
  auto reservation = std::make_unique<kirino::caption::Charge>(budget, bytes);
  if (management) {
    std::array<std::unique_ptr<Decoder>, 8> replacement;
    for (unsigned i = 0; i < staged.catalog.language_count; ++i) {
      const auto &l = staged.catalog.languages[i];
      if (l.supported) {
        replacement[l.language_tag] = stage(staged, l.language_tag);
        if (!replacement[l.language_tag])
          return KIRINO_INVALID_DATA;
      }
    }
    offset_ms = control.mode == 2 ? std::optional<int64_t>(control.milliseconds) : std::nullopt;
    decoders = std::move(replacement);
    state = std::move(staged);
    context_reservation = std::move(reservation);
    ++content_revision;
    return KIRINO_OK;
  }
  bool supported = !state.catalog.observed &&
                   (tag == 0 || (config.profile == KIRINO_CAPTION_PROFILE_C && group.id == 0x22));
  for (unsigned i = 0; i < state.catalog.language_count; ++i)
    supported |=
        state.catalog.languages[i].language_tag == tag && state.catalog.languages[i].supported;
  if (!supported) {
    state = std::move(staged);
    context_reservation = std::move(reservation);
    return KIRINO_OK;
  }
  size_t count = pending.size();
  for (const auto &items : timeline)
    count += items.size();
  if (count >= config.max_captions)
    return KIRINO_LIMIT;
  auto &decoder = decoders[tag];
  if (!decoder)
    decoder = stage(state, uint8_t(tag));
  if (!decoder)
    return KIRINO_UNSUPPORTED;
  if (!kirino::caption::milliseconds(assembly_pts, pts))
    pts = 0;
  if (parsed.bytes.empty()) {
    state = std::move(staged);
    context_reservation = std::move(reservation);
    return KIRINO_OK;
  }
  auto normalized = kirino_b24::packet(kind(), 1, body);
  DecodeResult decoded;
  auto status = decoder->Decode(normalized.data(), normalized.size(), pts, decoded);
  if (status == DecodeStatus::kError) {
    decoder.reset();
    return KIRINO_INVALID_DATA;
  }
  if (status == DecodeStatus::kGotCaption && decoded.caption) {
    if (config.profile == KIRINO_CAPTION_PROFILE_C && !state.catalog.observed)
      decoded.caption->iso6392_language_code = 0;
    if (!parsed.complete)
      decoded.caption->flags = aribcaption::CaptionFlags(decoded.caption->flags |
                                                         aribcaption::kCaptionFlagsIncompleteText);
    auto size = kirino::caption::charge(*decoded.caption);
    if (decoded.caption->regions.size() > config.max_regions ||
        size > config.max_retained_bytes - bytes ||
        retained > config.max_retained_bytes - bytes - size) {
      decoder.reset();
      return KIRINO_LIMIT;
    }
    if (serial == UINT64_MAX)
      return KIRINO_LIMIT;
    Pending item;
    item.reservation = std::make_shared<kirino::caption::Charge>(budget, size);
    item.serial = ++serial;
    item.tag = uint8_t(tag);
    item.detected = assembly_pts;
    item.physical_offset = assembly_offset;
    item.control = control;
    item.offset_ms = offset_ms;
    if (clock && clock->anchor.evidence) {
      item.anchor = clock->anchor.evidence->shared_from_this();
      item.anchor_stamp = clock->anchor;
    }
    item.caption = std::move(decoded.caption);
    pending.push_back(std::move(item));
    retained += size;
  }
  state = std::move(staged);
  context_reservation = std::move(reservation);
  return publish_ready(clock);
}

// B62 carries one TTML document per access unit with its native presentation
// time; the document's own timing is relative to the reference start time.
KirinoStatus KirinoCaption::feed_b62(const KirinoPacket &packet) {
  const auto &p = packet.view;
  if (p.epoch != config.epoch || (p.pts.valid && p.pts.epoch != config.epoch))
    return KIRINO_CANCELLED;
  if (p.codec != KIRINO_CODEC_B62 || !packet.mmt_sample)
    return KIRINO_UNSUPPORTED;
  if (p.payload_size > config.max_input_bytes)
    return KIRINO_LIMIT;
  if (p.corrupt || !p.payload || !p.payload_size)
    return KIRINO_INVALID_DATA;
  const auto &sample = *packet.mmt_sample;
  B62DecodeOptions options;
  int64_t ms = 0;
  if (kirino::caption::milliseconds(p.pts, ms))
    options.document_pts = ms;
  if (sample.header.subtitle_reference_start_pts &&
      kirino::caption::milliseconds(*sample.header.subtitle_reference_start_pts, ms))
    options.time_base_pts = ms;
  if (const auto &subtitle = sample.configuration->data.description.subtitle)
    options.operation_mode = subtitle->operation_mode == 0   ? B62OperationMode::kLive
                             : subtitle->operation_mode == 2 ? B62OperationMode::kProgram
                                                             : B62OperationMode::kSegment;
  options.discontinuity = p.discontinuity;
  std::vector<B62ResourceView> resources;
  resources.reserve(sample.resources.size());
  for (const auto &r : sample.resources)
    resources.push_back({r.subsample_number, r.bytes.data(), r.bytes.size(), nullptr});
  const B62ResourceContextView context_view{0, resources.data(), resources.size()};
  B62DecodeResult decoded;
  const auto status = b62->Decode(p.payload, p.payload_size, options, context_view, decoded);
  if (status == B62DecodeStatus::kError)
    return KIRINO_INVALID_DATA;
  if (status != B62DecodeStatus::kGotCaption)
    return KIRINO_OK;
  auto &items = timeline[0];
  // Admit the whole result or none of it. A repeated document yields cues
  // equal to published ones; a cue without a resolvable time stays unpublished.
  std::vector<std::pair<Caption *, size_t>> admitted;
  size_t bytes = 0;
  for (auto &caption : decoded.captions) {
    if (caption.pts == PTS_NOPTS)
      continue;
    if (std::any_of(items.begin(), items.end(), [&](const auto &d) {
          return d->caption->pts == caption.pts &&
                 d->caption->wait_duration == caption.wait_duration &&
                 d->caption->text == caption.text;
        }))
      continue;
    const auto size = kirino::caption::charge(caption, 7680, 4320);
    if (caption.regions.size() > config.max_regions || size > config.max_retained_bytes - bytes)
      return KIRINO_LIMIT;
    bytes += size;
    admitted.emplace_back(&caption, size);
  }
  if (pending.size() + items.size() + admitted.size() > config.max_captions ||
      bytes > config.max_retained_bytes || retained > config.max_retained_bytes - bytes ||
      serial > UINT64_MAX - admitted.size())
    return KIRINO_LIMIT;
  std::vector<std::shared_ptr<kirino::caption::Document>> documents;
  for (auto [caption, size] : admitted) {
    auto doc = std::make_shared<kirino::caption::Document>();
    doc->reservation = std::make_shared<kirino::caption::Charge>(budget, size);
    doc->start_lower = doc->start_upper = caption->pts;
    doc->text_complete = !(caption->flags & kCaptionFlagsIncompleteText);
    doc->caption = std::make_shared<const Caption>(std::move(*caption));
    documents.push_back(std::move(doc));
  }
  for (auto &doc : documents) {
    doc->serial = ++serial;
    retained += doc->reservation->documents;
    auto position =
        std::upper_bound(items.begin(), items.end(), doc->caption->pts,
                         [](int64_t pts, const auto &d) { return pts < d->caption->pts; });
    items.insert(position, std::move(doc));
  }
  if (!documents.empty())
    ++content_revision;
  return KIRINO_OK;
}

void KirinoCaption::reset(uint64_t epoch) {
  if (b62)
    b62->Reset();
  for (auto &decoder : decoders)
    decoder.reset();
  for (auto &items : timeline)
    items.clear();
  state = {};
  pending.clear();
  offset_ms.reset();
  context_reservation.reset();
  retained = 0;
  assembly_pts = {};
  watermark = {};
  assembly_offset = -1;
  config.epoch = epoch;
  ++content_revision;
}
