// SPDX-License-Identifier: MPL-2.0
#ifndef KIRINO_B24_LANGUAGE_CONTEXT_H
#define KIRINO_B24_LANGUAGE_CONTEXT_H

#include <cstddef>
#include <cstdint>
#include <kirino/types.h>

namespace kirino_b24 {
enum Admission {
  KIRINO_ARIB_CAPTION_OK,
  KIRINO_ARIB_CAPTION_PENDING,
  KIRINO_ARIB_CAPTION_DECODE_ERROR,
  KIRINO_ARIB_CAPTION_CAPACITY_EXCEEDED
};

struct Language {
  uint8_t language_tag = 0, iso6392[3]{}, format = 0, tcs = 0, dmf = 0, dc = 0, dc_valid = 0,
          rollup = 0, supported = 0;
};

struct Languages {
  uint64_t decoder_epoch = 0, catalog_revision = 0;
  uint8_t observed = 0, language_count = 0, selected_tag_valid = 0, selected_tag = 0,
          management_group = 0, management_version = 0, gap = 0, management_tmd = 0;
  Language languages[8]{};
};
} // namespace kirino_b24

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <vector>

namespace kirino_b24 {
inline uint16_t crc(const uint8_t *p, size_t n) {
  uint16_t value = 0;
  for (size_t i = 0; i < n; ++i) {
    value ^= uint16_t(p[i]) << 8;
    for (unsigned b = 0; b < 8; ++b)
      value = uint16_t((value << 1) ^ ((value & 0x8000) ? 0x1021 : 0));
  }
  return value;
}

inline uint32_t u24(const uint8_t *p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }

struct Group {
  uint8_t id = 0, version = 0;
  std::vector<uint8_t> body;
};

struct TimeControl {
  uint8_t mode = 0;
  int64_t milliseconds = 0;
  bool has_clock = false;
};

inline bool time_control(const Group &g, TimeControl &out) {
  if (g.body.empty())
    return false;
  out.mode = g.body[0] >> 6;
  if (out.mode == 3)
    return false;
  bool management = (g.id & 15) == 0;
  out.has_clock = management ? out.mode == 2 : out.mode != 0;
  if (!out.has_clock)
    return true;
  if (g.body.size() < 6)
    return false;
  const auto *p = g.body.data() + 1;
  for (unsigned i = 0; i < 5; ++i)
    if ((p[i] >> 4) > 9 || (i < 4 && (p[i] & 15) > 9))
      return false;
  auto decimal = [](uint8_t x) { return (x >> 4) * 10 + (x & 15); };
  auto hour = decimal(p[0]), minute = decimal(p[1]), second = decimal(p[2]);
  if ((!management && hour >= 24) || minute >= 60 || second >= 60)
    return false;
  out.milliseconds =
      ((int64_t(hour) * 60 + minute) * 60 + second) * 1000 + decimal(p[3]) * 10 + (p[4] >> 4);
  return true;
}

struct Assembly {
  uint8_t id = 0, version = 0, last = 0, next = 0;
  bool active = false;
  bool completed = false;
  bool discarded = false;
  bool discarded_management = false;
  std::vector<uint8_t> body;
  // Exact duplicates of the last link are harmless; conflicting repeats fail.
  std::vector<uint8_t> last_link;

  void clear() noexcept {
    active = completed = false;
    body.clear();
    last_link.clear();
    next = 0;
  }

  void discard() noexcept {
    clear();
    std::vector<uint8_t>().swap(body);
    std::vector<uint8_t>().swap(last_link);
  }

  int admit(const uint8_t *p, size_t n, uint32_t kind, size_t cap, Group &out) {
    discarded = discarded_management = false;
    auto remember_discard = [&]() {
      if (active) {
        discarded = true;
        discarded_management = (id & 0x0f) == 0;
      }
    };
    auto invalid = [&]() {
      remember_discard();
      clear();
      return KIRINO_ARIB_CAPTION_DECODE_ERROR;
    };
    if (n < 8 || p[0] != (kind ? 0x81 : 0x80) || p[1] != 0xff)
      return invalid();
    size_t start = 3 + (p[2] & 15);
    if (start > n || n - start < 5)
      return invalid();
    size_t bytes = size_t(p[start + 3]) << 8 | p[start + 4];
    if (bytes > n - start - 5)
      return invalid();
    uint8_t dgi = p[start] >> 2, ver = p[start] & 3, link = p[start + 1], end = p[start + 2];
    if (!((dgi <= 8) || (dgi >= 0x20 && dgi <= 0x28)) || link > end)
      return invalid();
    if (bytes > cap) {
      remember_discard();
      clear();
      return KIRINO_ARIB_CAPTION_CAPACITY_EXCEEDED;
    }
    if (completed && dgi == id && ver == version && end == last && link == end) {
      if (last_link.size() == bytes &&
          std::equal(last_link.begin(), last_link.end(), p + start + 5))
        return KIRINO_ARIB_CAPTION_PENDING;
      return invalid();
    }
    if (end == 0) {
      remember_discard();
      out = {dgi, ver, {p + start + 5, p + start + 5 + bytes}};
      clear();
      return KIRINO_ARIB_CAPTION_OK;
    }
    if (active && dgi == id && ver == version && end == last && link + 1 == next) {
      if (last_link.size() == bytes &&
          std::equal(last_link.begin(), last_link.end(), p + start + 5))
        return KIRINO_ARIB_CAPTION_PENDING;
      return invalid();
    }
    if (link == 0) {
      // Replacement is staged so an allocation failure retains the old
      // assembly.
      std::vector<uint8_t> staged(p + start + 5, p + start + 5 + bytes);
      remember_discard();
      body = staged;
      last_link = std::move(staged);
      id = dgi;
      version = ver;
      last = end;
      next = 1;
      active = true;
      completed = false;
      return KIRINO_ARIB_CAPTION_PENDING;
    }
    if (!active || id != dgi || version != ver || last != end || next != link)
      return invalid();
    if (body.size() > cap - bytes) {
      remember_discard();
      clear();
      return KIRINO_ARIB_CAPTION_CAPACITY_EXCEEDED;
    }
    auto staged = body;
    staged.insert(staged.end(), p + start + 5, p + start + 5 + bytes);
    std::vector<uint8_t> staged_link(p + start + 5, p + start + 5 + bytes);
    if (link == end) {
      out = {dgi, ver, std::move(staged)};
      active = false;
      completed = true;
      std::vector<uint8_t>().swap(body);
      last_link.swap(staged_link);
    } else {
      body.swap(staged);
      last_link.swap(staged_link);
      ++next;
    }
    return link == end ? KIRINO_ARIB_CAPTION_OK : KIRINO_ARIB_CAPTION_PENDING;
  }
};

struct Definition {
  uint64_t order;
  std::vector<uint8_t> unit;
};

using Definitions = std::map<uint32_t, Definition>;

struct State {
  Languages catalog{};
  std::vector<uint8_t> management;
  // Index 8 is shared management scope; statements use their actual tag.
  std::array<Definitions, 9> definitions;
  uint64_t next_order = 1;
  Assembly assembly;
};

inline bool
retain_definitions(State &state, unsigned scope,
                   std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &definitions) {
  if (scope >= state.definitions.size())
    return false;
  for (auto &[key, unit] : definitions) {
    if (state.next_order == UINT64_MAX)
      return false;
    state.definitions[scope].insert_or_assign(key, Definition{state.next_order++, std::move(unit)});
  }
  return true;
}

inline std::map<uint32_t, const Definition *> merged_definitions(const State &state,
                                                                 unsigned language_tag) {
  std::map<uint32_t, const Definition *> merged;
  if (language_tag > 7)
    return merged;
  for (unsigned scope : {8u, language_tag})
    for (const auto &[key, definition] : state.definitions[scope]) {
      auto found = merged.find(key);
      if (found == merged.end() || found->second->order < definition.order)
        merged[key] = &definition;
    }
  return merged;
}

// Extract one canonical definition per transmitted character code. All font
// boundaries are validated before anything is replayed into the upstream
// decoder.
inline bool drcs(const uint8_t *p, size_t n, uint8_t parameter,
                 std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &out) {
  if (!n)
    return false;
  size_t offset = 1;
  for (unsigned code = 0; code < p[0]; ++code) {
    size_t begin = offset;
    if (n - offset < 3)
      return false;
    uint16_t character = uint16_t(p[offset]) << 8 | p[offset + 1];
    unsigned fonts = p[offset + 2];
    offset += 3;
    if (parameter == 0x30 && ((character >> 8) < 0x41 || (character >> 8) > 0x4f ||
                              (character & 255) < 0x21 || (character & 255) > 0x7e))
      return false;
    if (!fonts)
      return false;
    for (unsigned font = 0; font < fonts; ++font) {
      if (n - offset < 1)
        return false;
      unsigned mode = p[offset++] & 15;
      if (mode <= 1) {
        if (n - offset < 3)
          return false;
        unsigned depth = unsigned(p[offset]) + 2, width = p[offset + 1], height = p[offset + 2];
        offset += 3;
        if (depth > 255 || !width || !height)
          return false;
        unsigned bits = 0;
        for (unsigned d = depth - 1; d; d >>= 1)
          ++bits;
        size_t bytes = (size_t(width) * height * bits + 7) / 8;
        if (bytes > n - offset)
          return false;
        offset += bytes;
      } else {
        if (n - offset < 4)
          return false;
        size_t bytes = size_t(p[offset + 2]) << 8 | p[offset + 3];
        offset += 4;
        if (bytes > n - offset)
          return false;
        offset += bytes;
      }
    }
    std::vector<uint8_t> unit{0x1f, parameter, 0, 0, 0, 1};
    unit.insert(unit.end(), p + begin, p + offset);
    size_t length = unit.size() - 5;
    unit[2] = uint8_t(length >> 16);
    unit[3] = uint8_t(length >> 8);
    unit[4] = uint8_t(length);
    uint32_t key =
        uint32_t(parameter) << 16 |
        (parameter == 0x30
             ? (character & 0x0f7f)
             : (character >= 0xec00 && character <= 0xf8ff ? character : character & 0x7f7f));
    out.emplace_back(key, std::move(unit));
  }
  return offset == n;
}

struct ParsedUnits {
  std::vector<uint8_t> bytes;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> definitions;
  bool complete = true;
};

inline bool units(const uint8_t *p, size_t n, bool management, ParsedUnits &out) {
  size_t offset = 0;
  while (offset < n) {
    if (n - offset < 5 || p[offset] != 0x1f)
      return false;
    const auto begin = offset;
    uint8_t parameter = p[offset + 1];
    size_t bytes = u24(p + offset + 2);
    offset += 5;
    if (bytes > n - offset)
      return false;
    bool accepted = !(management && (parameter == 0x28 || parameter == 0x2c || parameter == 0x35));
    if (parameter == 0x30 || parameter == 0x31) {
      std::vector<std::pair<uint32_t, std::vector<uint8_t>>> candidate;
      accepted = drcs(p + offset, bytes, parameter, candidate);
      if (accepted)
        out.definitions.insert(out.definitions.end(), std::make_move_iterator(candidate.begin()),
                               std::make_move_iterator(candidate.end()));
    }
    if (accepted && bytes)
      out.bytes.insert(out.bytes.end(), p + begin, p + offset + bytes);
    out.complete &= accepted;
    offset += bytes;
  }
  return true;
}

inline bool parse(const Group &group, Languages &catalog, size_t &loop, ParsedUnits &parsed) {
  const auto &b = group.body;
  if (b.empty())
    return false;
  unsigned tmd = b[0] >> 6;
  bool management = (group.id & 0xf) == 0;
  size_t offset = 1 + ((management ? tmd == 2 : tmd == 1 || tmd == 2) ? 5 : 0);
  if (offset > b.size())
    return false;
  if (management) {
    if (offset == b.size())
      return false;
    unsigned count = b[offset++];
    if (count > 8)
      return false;
    catalog.observed = 1;
    catalog.language_count = uint8_t(count);
    catalog.management_group = group.id;
    catalog.management_version = group.version;
    catalog.management_tmd = uint8_t(tmd);
    uint8_t seen = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (b.size() - offset < 5)
        return false;
      auto &entry = catalog.languages[i];
      entry.language_tag = b[offset] >> 5;
      entry.dmf = b[offset++] & 15;
      if (seen & (1 << entry.language_tag))
        return false;
      seen |= 1 << entry.language_tag;
      entry.dc_valid = entry.dmf >= 12 && entry.dmf <= 14;
      if (entry.dc_valid) {
        if (offset == b.size())
          return false;
        entry.dc = b[offset++];
      }
      if (b.size() - offset < 4)
        return false;
      std::copy_n(b.data() + offset, 3, entry.iso6392);
      offset += 3;
      entry.format = b[offset] >> 4;
      entry.tcs = (b[offset] >> 2) & 3;
      entry.rollup = b[offset++] & 3;
    }
  }
  if (b.size() - offset < 3)
    return false;
  size_t bytes = u24(b.data() + offset);
  offset += 3;
  loop = offset;
  return bytes <= b.size() - offset && units(b.data() + offset, bytes, management, parsed);
}

inline bool language_supported(const Language &language, uint8_t tmd,
                               KirinoCaptionProfile profile) {
  if (profile == KIRINO_CAPTION_PROFILE_C)
    return tmd == 0 && language.format == 15 && language.tcs == 0 && language.rollup == 0 &&
           language.dmf == 10 && language.language_tag < 2 && language.iso6392[0] == 'j' &&
           language.iso6392[1] == 'p' && language.iso6392[2] == 'n';
  return profile == KIRINO_CAPTION_PROFILE_A && tmd != 3 && language.tcs <= 1 &&
         language.rollup == 0 &&
         (language.format == 6 || (language.format >= 8 && language.format <= 11));
}

inline std::vector<uint8_t> packet(uint32_t kind, uint8_t id, const std::vector<uint8_t> &body) {
  std::vector<uint8_t> out{
      uint8_t(kind ? 0x81 : 0x80), 0xff, 0xf0, uint8_t(id << 2), 0, 0, uint8_t(body.size() >> 8),
      uint8_t(body.size())};
  out.insert(out.end(), body.begin(), body.end());
  auto value = crc(out.data() + 3, out.size() - 3);
  out.push_back(uint8_t(value >> 8));
  out.push_back(uint8_t(value));
  return out;
}

inline const Language *selected(const State &state) {
  if (!state.catalog.selected_tag_valid)
    return nullptr;
  for (unsigned i = 0; i < state.catalog.language_count; ++i)
    if (state.catalog.languages[i].language_tag == state.catalog.selected_tag)
      return &state.catalog.languages[i];
  return nullptr;
}

inline size_t context_bytes(const State &state) {
  // This is a logical retained ownership bound, independent of single-PES
  // document limits. Allocator overhead and transient staging are separate.
  size_t charge = sizeof(State), count = 0;
  auto add = [&](size_t bytes) {
    if (bytes > std::numeric_limits<size_t>::max() - charge)
      return false;
    charge += bytes;
    return true;
  };
  if (!add(state.management.capacity()) || !add(state.assembly.body.capacity()) ||
      !add(state.assembly.last_link.capacity()))
    return std::numeric_limits<size_t>::max();
  for (const auto &map : state.definitions)
    for (const auto &[key, definition] : map) {
      (void)key;
      if (++count > 4096 || !add(128) || !add(definition.unit.capacity()))
        return std::numeric_limits<size_t>::max();
    }
  return charge;
}

inline bool within_context_budget(const State &state) {
  constexpr size_t cap = 512 * 1024;
  return context_bytes(state) <= cap;
}
} // namespace kirino_b24
#endif
