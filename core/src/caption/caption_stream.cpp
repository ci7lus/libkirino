// SPDX-License-Identifier: MPL-2.0
#include "caption_internal.hpp"
#include "timing/timestamp_domain.hpp"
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

size_t charge(const Caption &c) noexcept {
  size_t total = sizeof(Caption) + c.text.capacity();
  auto add = [&](size_t n) {
    if (n > SIZE_MAX - total)
      total = SIZE_MAX;
    else
      total += n;
  };
  add(c.regions.capacity() * sizeof(CaptionRegion));
  size_t chars = 0;
  for (const auto &r : c.regions) {
    if (r.width < 0 || r.width > 3840 || r.height < 0 || r.height > 2160 || r.x < -3840 ||
        r.x > 3840 || r.y < -2160 || r.y > 2160)
      return SIZE_MAX;
    add(r.chars.capacity() * sizeof(CaptionChar));
    chars += r.chars.size();
    for (const auto &ch : r.chars) {
      if (ch.char_width < 0 || ch.char_width > 1920 || ch.char_height < 0 ||
          ch.char_height > 1080 || ch.char_horizontal_spacing < 0 ||
          ch.char_horizontal_spacing > 1920 || ch.char_vertical_spacing < 0 ||
          ch.char_vertical_spacing > 1080 || !std::isfinite(ch.char_horizontal_scale) ||
          ch.char_horizontal_scale <= 0 || ch.char_horizontal_scale > 4 ||
          !std::isfinite(ch.char_vertical_scale) || ch.char_vertical_scale <= 0 ||
          ch.char_vertical_scale > 4)
        return SIZE_MAX;
    }
  }
  if (chars > 4096 || c.drcs_map.size() > 256 || c.plane_width <= 0 || c.plane_height <= 0 ||
      c.plane_width > 1920 || c.plane_height > 1080)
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

KirinoCaption::KirinoCaption(KirinoCaptionConfig requested) : config(requested), renderer(context) {
  if (!config.max_input_bytes)
    config.max_input_bytes = 1024 * 1024;
  if (!config.max_retained_bytes)
    config.max_retained_bytes = 8 * 1024 * 1024;
  if (!config.max_captions)
    config.max_captions = 64;
  if (!config.max_image_bytes)
    config.max_image_bytes = 16 * 1024 * 1024;
  if (!config.max_regions)
    config.max_regions = 64;
}

KirinoStatus KirinoCaption::initialize() {
  decoder = stage(state);
  return decoder && renderer.Initialize() ? KIRINO_OK : KIRINO_UNSUPPORTED;
}

std::unique_ptr<Decoder> KirinoCaption::stage(const kirino_b24::State &s) {
  auto d = std::make_unique<Decoder>(context);
  const auto *language = kirino_b24::selected(s);
  if (language && !language->supported)
    return {};
  if (!d->Initialize(language && language->tcs == 1 ? EncodingScheme::kARIB_STD_B24_UTF8
                                                    : EncodingScheme::kARIB_STD_B24_JIS))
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
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> definitions;
    if (!kirino_b24::parse({s.catalog.management_group, s.catalog.management_version, s.management},
                           unused, loop, definitions))
      return {};
    auto settings = kirino_b24::nonempty_units(s.management, loop);
    body.insert(body.end(), {uint8_t(settings.size() >> 16), uint8_t(settings.size() >> 8),
                             uint8_t(settings.size())});
    body.insert(body.end(), settings.begin(), settings.end());
    auto management = kirino_b24::packet(0, 0, body);
    if (d->Decode(management.data(), management.size(), PTS_NOPTS, ignored) == DecodeStatus::kError)
      return {};
  }
  for (const auto &[key, definition] :
       kirino_b24::merged_definitions(s, language ? language->language_tag : 0)) {
    (void)key;
    const auto &u = definition->unit;
    std::vector<uint8_t> statement{0, uint8_t(u.size() >> 16), uint8_t(u.size() >> 8),
                                   uint8_t(u.size())};
    statement.insert(statement.end(), u.begin(), u.end());
    auto packet = kirino_b24::packet(0, 1, statement);
    if (d->Decode(packet.data(), packet.size(), PTS_NOPTS, ignored) == DecodeStatus::kError)
      return {};
  }
  return d;
}

KirinoStatus KirinoCaption::feed(const KirinoPacketView &p) {
  if (p.epoch != config.epoch || p.pts.epoch != config.epoch)
    return KIRINO_CANCELLED;
  if (p.codec != KIRINO_CODEC_ARIB_CAPTION)
    return KIRINO_UNSUPPORTED;
  if (p.payload_size > config.max_input_bytes)
    return KIRINO_LIMIT;
  if (p.corrupt || !p.payload || !p.payload_size) {
    state.assembly.discard();
    return KIRINO_INVALID_DATA;
  }
  int64_t pts = 0;
  if (!kirino::caption::milliseconds(p.pts, pts))
    return KIRINO_INVALID_DATA;
  if (!state.assembly.active)
    assembly_pts = p.pts;
  kirino_b24::Group group;
  auto result = state.assembly.admit(p.payload, p.payload_size, 0,
                                     std::min<size_t>(config.max_input_bytes, 65535), group);
  if (state.assembly.discarded)
    assembly_pts = p.pts;
  auto assembly_bytes = kirino_b24::context_bytes(state);
  if (!kirino_b24::within_context_budget(state) || assembly_bytes > config.max_retained_bytes ||
      retained > config.max_retained_bytes - assembly_bytes) {
    state.assembly.discard();
    return KIRINO_LIMIT;
  }
  if (result == kirino_b24::KIRINO_ARIB_CAPTION_PENDING)
    return KIRINO_OK;
  if (result != kirino_b24::KIRINO_ARIB_CAPTION_OK)
    return result == kirino_b24::KIRINO_ARIB_CAPTION_CAPACITY_EXCEEDED ? KIRINO_LIMIT
                                                                       : KIRINO_INVALID_DATA;
  kirino_b24::Languages observed{};
  size_t loop = 0;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> definitions;
  if (!kirino_b24::parse(group, observed, loop, definitions))
    return KIRINO_INVALID_DATA;
  bool management = (group.id & 15) == 0;
  unsigned scope = management ? 8 : (group.id & 15) - 1;
  if (!management && state.catalog.observed && (group.id & 0x20) != state.catalog.management_group)
    return KIRINO_OK;
  auto staged = state;
  if (management) {
    if (state.catalog.observed && state.catalog.management_group == group.id &&
        state.catalog.management_version == group.version)
      return state.management == group.body ? KIRINO_OK : KIRINO_INVALID_DATA;
    staged.definitions = {};
    staged.next_order = 1;
    staged.management = group.body;
    for (unsigned i = 0; i < observed.language_count; ++i) {
      auto &l = observed.languages[i];
      if (l.supported && (!config.language_tag || config.language_tag == l.language_tag + 1)) {
        observed.selected_tag = l.language_tag;
        observed.selected_tag_valid = 1;
        break;
      }
    }
    staged.catalog = observed;
  }
  if (!kirino_b24::retain_definitions(staged, scope, definitions))
    return KIRINO_LIMIT;
  auto context_bytes = kirino_b24::context_bytes(staged);
  if (!kirino_b24::within_context_budget(staged) || context_bytes > config.max_retained_bytes ||
      retained > config.max_retained_bytes - context_bytes)
    return KIRINO_LIMIT;
  if (management) {
    auto replacement = stage(staged);
    if (staged.catalog.selected_tag_valid && !replacement)
      return KIRINO_INVALID_DATA;
    decoder = std::move(replacement);
    state = std::move(staged);
    return KIRINO_OK;
  }
  unsigned selected = state.catalog.observed ? state.catalog.selected_tag : 0;
  if ((state.catalog.observed && !state.catalog.selected_tag_valid) || scope != selected) {
    state = std::move(staged);
    return KIRINO_OK;
  }
  if (timeline.size() >= config.max_captions)
    return KIRINO_LIMIT;
  if (!decoder)
    decoder = stage(state);
  if (!decoder)
    return KIRINO_UNSUPPORTED;
  if (!kirino::caption::milliseconds(assembly_pts, pts))
    return KIRINO_INVALID_DATA;
  auto units = kirino_b24::nonempty_units(group.body, loop);
  std::vector<uint8_t> body(group.body.begin(), group.body.begin() + loop - 3);
  body.insert(body.end(),
              {uint8_t(units.size() >> 16), uint8_t(units.size() >> 8), uint8_t(units.size())});
  body.insert(body.end(), units.begin(), units.end());
  auto normalized = kirino_b24::packet(0, 1, body);
  DecodeResult decoded;
  auto status = decoder->Decode(normalized.data(), normalized.size(), pts, decoded);
  if (status == DecodeStatus::kError) {
    decoder.reset();
    return KIRINO_INVALID_DATA;
  }
  if (status == DecodeStatus::kGotCaption && decoded.caption) {
    auto bytes = kirino::caption::charge(*decoded.caption);
    if (decoded.caption->regions.size() > config.max_regions ||
        bytes > config.max_retained_bytes - context_bytes ||
        retained > config.max_retained_bytes - context_bytes - bytes) {
      decoder.reset();
      return KIRINO_LIMIT;
    }
    if (!timeline.empty() && decoded.caption->pts < timeline.back().caption->pts) {
      decoder.reset();
      return KIRINO_INVALID_DATA;
    }
    if (serial == UINT64_MAX)
      return KIRINO_LIMIT;
    timeline.push_back({++serial, bytes, std::move(decoded.caption)});
    retained += bytes;
  }
  state = std::move(staged);
  return KIRINO_OK;
}

void KirinoCaption::reset(uint64_t epoch) {
  decoder.reset();
  renderer.Flush();
  state = {};
  timeline.clear();
  retained = 0;
  rendered_serial = 0;
  assembly_pts = {};
  config.epoch = epoch;
}
